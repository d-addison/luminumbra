#include "../support/UniqueTempPath.h"
#include "TerrainCullingTestPeer.h"
#include "luminumbra_common/animation/AnimationRuntime.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "pass_resource_probe.h"
#include "rendering/rhi/DebugGroups.h"
#include "rhi_7g_fixture.h"
#include "synthetic_mesh_fixture.h"

#include <utility>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using Peer = TerrainCullingTestPeer;
using TestSupport::DeferredScene;
using Player = luminumbra::animation::AnimationPlayerComponent;

// Observe the actual order, including each single-command diagnostic draw.
struct SceneProbe {
    static inline SceneProbe* active = nullptr;
    PFNGLMULTIDRAWELEMENTSINDIRECTPROC multi = glMultiDrawElementsIndirect;
    PFNGLDRAWELEMENTSINDIRECTPROC one = glDrawElementsIndirect;
    PFNGLDRAWELEMENTSINSTANCEDPROC batch = glDrawElementsInstanced;
    PFNGLDRAWELEMENTSINSTANCEDBASEINSTANCEPROC item = glDrawElementsInstancedBaseInstance;
    PFNGLDRAWELEMENTSPROC skin = glDrawElements;
    std::string order;
    SceneProbe() {
        active = this;
        glMultiDrawElementsIndirect =
            [](GLenum mode, GLenum type, const void* offset, GLsizei count, GLsizei stride) {
                active->order += 'T';
                EXPECT_EQ(count, 4);
                active->multi(mode, type, offset, count, stride);
            };
        glDrawElementsIndirect = [](GLenum mode, GLenum type, const void* offset) {
            active->order += 'T';
            active->one(mode, type, offset);
        };
        glDrawElementsInstanced =
            [](GLenum mode, GLsizei n, GLenum type, const void* offset, GLsizei count) {
                active->order += 'I';
                EXPECT_EQ(count, 2);
                active->batch(mode, n, type, offset, count);
            };
        glDrawElementsInstancedBaseInstance = [](GLenum mode,
                                                 GLsizei n,
                                                 GLenum type,
                                                 const void* offset,
                                                 GLsizei count,
                                                 GLuint base) {
            active->order += 'I';
            active->item(mode, n, type, offset, count, base);
        };
        glDrawElements = [](GLenum mode, GLsizei n, GLenum type, const void* offset) {
            active->order += 'S';
            active->skin(mode, n, type, offset);
        };
    }
    ~SceneProbe() {
        glMultiDrawElementsIndirect = multi;
        glDrawElementsIndirect = one;
        glDrawElementsInstanced = batch;
        glDrawElementsInstancedBaseInstance = item;
        glDrawElements = skin;
        active = nullptr;
    }
};

struct MixedFrame : DeferredScene {
    TestSupport::ScopedTempFile asset{"scene-swap-", ".lmesh"};
    std::unique_ptr<RenderPipeline> pipeline = std::make_unique<RenderPipeline>();
    static constexpr auto key = "procgen://scene_swap";
    Rhi::GeometryHandle resident;
    unsigned draws = 0;

    explicit MixedFrame(TestSupport::MigrationCapture& output)
        : DeferredScene(output) {
        pass.init_skinned_mesh(input.root_path);
        luminumbra::test::WriteTwoBoneMesh(asset.Path());
        import_skin();
        ctx.skinned_albedo_layer = 0;
        ctx.skinned_normal_layer = 1;
    }
    void import_skin() {
        ctx.skinned_textures = RenderProbe::Array(resources, "skinned_textures", layers);
    }
    void populate(bool replacement) {
        auto& pool = Peer::TerrainPool(*pipeline);
        if (replacement) {
            pipeline->prepare_world_swap();
            glFinish();
            pool.clear();
            pool.reclaim();
            entities = entt::registry{};
            pass.destroy_gbuffer(resources);
            resources.reset();
            import_samples();
            import_skin();
        }
        std::array<u32, 4> handles{};
        constexpr std::array indices{0u, 1u, 2u, 0u, 2u, 3u};
        for (unsigned i = 0; i < handles.size(); ++i) {
            // The live submitter adds each chunk's world origin back.
            const float x =
                (static_cast<float>(i) - 1.5f) * 4.f - static_cast<float>(i * CHUNK_SIZE_X);
            const auto material = 11u + i;
            const std::array<VoxelVertex, 4> terrain{{{{x - 2, -3, -6}, {0, 0, 1}, material},
                                                      {{x + 2, -3, -6}, {0, 0, 1}, material},
                                                      {{x + 2, 3, -6}, {0, 0, 1}, material},
                                                      {{x - 2, 3, -6}, {0, 0, 1}, material}}};
            handles[i] = pool.allocate(terrain.data(), 4, indices.data(), 6, "swap");
            ASSERT_NE(handles[i], pool.kInvalid);
        }
        input.submit_terrain_chunks = Peer::TerrainSubmitter(*pipeline, handles);
        const float h = replacement ? 1.5f : .6f;
        pass.register_cached_mesh(key,
                                  MeshLoader::CreateFromArrays({{{-1, -h, 0}, {0, 0, 1}, {0, 0}},
                                                                {{1, -h, 0}, {0, 0, 1}, {1, 0}},
                                                                {{0, h, 0}, {0, 0, 1}, {.5f, 1}}},
                                                               {0, 1, 2}));
        for (const float x : {-3.f, 3.f}) {
            const auto entity = entities.create();
            entities.emplace<Components::TransformComponent>(entity).position = {x, 0, -4};
            auto& mesh = entities.emplace<Components::StaticMeshComponent>(entity);
            mesh.meshPath = key;
            mesh.materialId = 23;
        }
        const auto actor = entities.create();
        entities.emplace<Components::TransformComponent>(actor).position = {-4, 0, -3};
        auto& skin = entities.emplace<Components::SkinnedMeshComponent>(actor);
        skin.meshPath = asset.Path().filename().string();
        skin.materialId = 17;
        auto& palette = entities.emplace<Player>(actor).palette;
        palette.assign(32, 0);
        for (unsigned i = 0; i < 32; i += 16)
            palette[i] = palette[i + 5] = palette[i + 10] = palette[i + 15] = 1;
        if (replacement)
            palette[29] = .5f;
        // Drain the optional static LOD probes ahead of the two-bone upload.
        for (unsigned attempt = 0; attempt < 5; ++attempt) {
            if (!pass.prepare_meshes(
                         entities, asset.Path().parent_path(), UploadPresentation::Settled)
                     .pending)
                break;
        }
        const auto cached = pass.cached_mesh(key);
        if (!cached.has_value())
            FAIL() << "Static mesh missing after preparation";
        resident = cached->geometry;
        ASSERT_TRUE(pass.cached_mesh(skin.meshPath, true).has_value());
        resize(1);
        select(FarWorldMode::Legacy);
    }

    void reject(Rhi::GeometryHandle old) {
        const Rhi::GBufferBegin stage{resources,
                                      pass.gbuffer().target,
                                      {width, height},
                                      false,
                                      ctx.gbuffer_samples(resources)};
        const Rhi::GBufferProgram pipeline_state{stage,
                                                 pass.instanced_static_mesh_shader()->handle(),
                                                 true,
                                                 Rhi::GBufferProducer::Static};
        auto& encoder = Rhi::current_device().graphics();
        ASSERT_TRUE(encoder.begin_gbuffer(stage));
        ASSERT_TRUE(encoder.bind_gbuffer(pipeline_state));
        Rhi::InstanceStreams storage;
        storage.create();
        const std::array transforms{glm::mat4(1)};
        const std::array surfaces{StaticInstanceSurface{}};
        unsigned writes = 0;
        const auto join = [&](Rhi::ProgramHandle) {
            ++writes;
        };
        const auto issue = [&](Rhi::GeometryHandle mesh) {
            return encoder.draw_instances({.pipeline = pipeline_state,
                                           .batch = {storage.handle(), mesh, 3, transforms},
                                           .surfaces = surfaces,
                                           .material = 23,
                                           .texture = nullptr,
                                           .wind = 0,
                                           .alpha_test = 0,
                                           .flat = false,
                                           .leaf_surface = false,
                                           .cull = true,
                                           .split_ids = true,
                                           .identity = Rhi::ParameterWriter(join)});
        };
        glActiveTexture(GL_TEXTURE7);
        SceneProbe probe;
        const auto current = resident;
        ASSERT_NE(old, current);
        EXPECT_FALSE(issue(old));
        EXPECT_EQ(writes, 0u);
        EXPECT_TRUE(probe.order.empty());
        EXPECT_EQ(state(GL_ACTIVE_TEXTURE), GL_TEXTURE7);
        EXPECT_EQ(state(GL_ARRAY_BUFFER_BINDING), 0);
        EXPECT_TRUE(issue(current));
        EXPECT_EQ(writes, 1u);
        EXPECT_EQ(probe.order, "I");
        Rhi::finish_gbuffer();
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }

    Pixels frame(const std::string& label, bool external = false, bool ids = false) {
        SCOPED_TRACE(label);
        DiagnosticTargets target;
        DiagnosticDrawTable table;
        std::optional<GBufferDiagnosticCapture> diagnostic;
        if (ids)
            diagnostic.emplace(target, table);
        ctx.frozen_replay = external;
        Peer::TerrainMode(*pipeline, ctx.far_world_ladder, external);
        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);
        SceneProbe probe;
        const auto stats = external ? pass.execute_external(ctx, entities, input)
                                    : pass.execute(ctx, entities, input, {.cull_enabled = GL_TRUE});
        EXPECT_EQ(stats.refusal, FarWorldRefusal::None);
        EXPECT_EQ(probe.order, ids ? "TTTTIIS" : "TIS");
        draws += static_cast<unsigned>(probe.order.size());
        EXPECT_EQ(state(GL_DRAW_FRAMEBUFFER_BINDING), 0);
        EXPECT_EQ(state(GL_VERTEX_ARRAY_BINDING), 0);
        EXPECT_TRUE(glIsEnabled(GL_CULL_FACE));
        EXPECT_EQ(Rhi::debug_group_depth(), 0);
        if (label.empty())
            return {};
        const auto commands = pipeline->terrain_command_bytes();
        EXPECT_EQ(commands.size(), 4 * sizeof(Rhi::TerrainStream::Command));
        capture.plane(label + "_commands", 4, 1, "MDI", commands.size(), commands);
        const auto origins = std::as_bytes(pipeline->terrain_origins());
        EXPECT_EQ(origins.size(), 4 * sizeof(glm::vec4));
        capture.plane(label + "_origins", 4, 1, "RGBA32F", origins.size(), origins);
        auto pixels = record(label, ids ? target.texture() : 0);
        for (unsigned material : {11u, 12u, 13u, 14u, 17u, 23u}) {
            EXPECT_TRUE(std::ranges::any_of(pixels.normal, [&](const auto& p) {
                return p[3] == material;
            })) << material;
        }
        if (diagnostic.has_value()) {
            EXPECT_TRUE(diagnostic->complete());
            EXPECT_TRUE(diagnostic->snapshot_ready());
            const auto json = table.json();
            capture.plane(label + "_joins",
                          static_cast<unsigned>(json.size()),
                          1,
                          "JSON",
                          json.size(),
                          std::as_bytes(std::span(json)));
            for (const auto& id : pixels.ids) {
                if (!id[0])
                    continue;
                const auto* resolved = table.resolve(id[0]);
                EXPECT_NE(resolved, nullptr);
                if (resolved) {
                    EXPECT_EQ(id, *resolved);
                }
            }
        }
        return pixels;
    }
};

TEST(RhiMigration, SceneGenerationAfterSwap) {
    luminumbra_shieldrt::HiddenGlContext context("scene-swap");
    ASSERT_TRUE(context.ready()) << context.error();
    TestSupport::MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                                          luminumbra_shieldrt::GlString(GL_VERSION));
    MixedFrame scene(capture);
    ASSERT_NO_FATAL_FAILURE(scene.populate(false));
    // Frozen replay cannot grow an unvisited slot.
    for (std::size_t i = 1; i < TerrainStreamRing::kSlotCount; ++i)
        scene.frame("");
    const auto before = scene.frame("before", false, true);
    const auto old = scene.resident;
    const auto target = scene.pass.gbuffer().target;
    ASSERT_NO_FATAL_FAILURE(scene.populate(true));
    ASSERT_NE(target, scene.pass.gbuffer().target);
    scene.reject(old);
    for (unsigned scale : {2u, 1u}) {
        scene.resize(scale);
        for (auto mode : {FarWorldMode::Legacy, FarWorldMode::Ladder}) {
            scene.select(mode);
            const std::string prefix =
                std::string(scene.ctx.far_world_ladder ? "ladder_" : "legacy_") +
                (scale == 1 ? "full_" : "half_");
            const auto known = scene.frame(prefix + "known");
            if (scale == 1) {
                EXPECT_NE(known.depth, before.depth);
            }
            EXPECT_EQ(known.depth, scene.frame(prefix + "replay", true).depth);
            EXPECT_EQ(known.albedo, scene.frame(prefix + "ids", false, true).albedo);
        }
    }
    capture.finish(scene.draws, 0, "MDI/instances/skin/joins/greater/cull/vao0/fbo0", glGetError());
}
} // namespace
